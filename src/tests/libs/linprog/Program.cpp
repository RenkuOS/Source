/*
 * Copyright 2007-2008, Christof Lutteroth, lutteroth@cs.auckland.ac.nz
 * Copyright 2007-2008, James Kim, jkim202@ec.auckland.ac.nz
 * Distributed under the terms of the MIT License.
 */

#include <SupportDefs.h>

#include "LinearSpec.h"

#include <math.h>
#include <stdio.h>


using namespace LinearProgramming;


void
PrintResults(const VariableList& list)
{
	for (int32 i = 0; i < list.CountItems(); i++)
		printf("Variable %i = %f\n", (int)i, list.ItemAt(i)->Value());
}


void
Test1()
{
	LinearSpec ls;
	Variable* x1 = ls.AddVariable();
	Variable* x2 = ls.AddVariable();
	
	Constraint* c1 = ls.AddConstraint(1.0, x1, OperatorType(kLE), 108);	
	Constraint* c2 = ls.AddConstraint(1.0, x2, OperatorType(kGE), 113);
	
	ls.Solve();
	printf("ls: %s\n", ls.ToString().String());
	
	ls.RemoveConstraint(c2);
	ls.Solve();
	printf("ls: %s\n", ls.ToString().String());

	c2 = ls.AddConstraint(1.0, x2, OperatorType(kGE), 113);
	ls.Solve();
	printf("ls: %s\n", ls.ToString().String());
}


void
SoftConstraints()
{
	printf("SoftConstraints\n\n");

	LinearSpec ls;
	Variable* x1 = ls.AddVariable();
	x1->SetLabel("label_x1");
	Variable* x2 = ls.AddVariable();
	x2->SetLabel("label_x2");
	Variable* x3 = ls.AddVariable();
	x3->SetLabel("label_x3");

	Constraint* c1 = ls.AddConstraint(1, x1, kEQ, 0);
	Constraint* c2 = ls.AddConstraint(1, x1, -1, x2, kLE, 0);
	Constraint* c3 = ls.AddConstraint(1, x2, -1, x3, kLE, 0);
	Constraint* c4 = ls.AddConstraint(1, x3, -1, x1, kEQ, 20);
	
	Constraint* c5 = ls.AddConstraint(1, x2, -1, x1, kEQ, 10, 5, 5);
	Constraint* c6 = ls.AddConstraint(1, x3, -1, x2, kEQ, 5, 5, 5);

	ls.Solve();
	printf("ls: %s\n", ls.ToString().String());
	PrintResults(ls.AllVariables());

	ls.RemoveConstraint(c6);
	ls.Solve();
	printf("ls: %s\n", ls.ToString().String());
	PrintResults(ls.UsedVariables());
}


void
SoftInequalityConstraints()
{
	printf("SoftInequalityConstraints\n\n");

	LinearSpec ls;
	Variable* x1 = ls.AddVariable();
	x1->SetLabel("label_x1");
	Variable* x2 = ls.AddVariable();
	x2->SetLabel("label_x2");
	Variable* x3 = ls.AddVariable();
	x3->SetLabel("label_x3");

	Constraint* c1 = ls.AddConstraint(1, x1, kEQ, 0);
	Constraint* c2 = ls.AddConstraint(1, x1, -1, x2, kLE, 0);
	Constraint* c3 = ls.AddConstraint(1, x2, -1, x3, kLE, 0);
	Constraint* c4 = ls.AddConstraint(1, x3, -1, x1, kEQ, 20);
	
	Constraint* c5 = ls.AddConstraint(1, x2, -1, x1, kEQ, 15, 5, 5);
	Constraint* c6 = ls.AddConstraint(1, x3, -1, x2, kGE, 10, 5000, 5);

	ls.Solve();
	printf("ls: %s\n", ls.ToString().String());
	PrintResults(ls.AllVariables());

	ls.RemoveConstraint(c6);
	ls.Solve();
	printf("ls: %s\n", ls.ToString().String());
	PrintResults(ls.UsedVariables());
}


bool
ReplaceLeftSide()
{
	LinearSpec ls;
	Variable* x1 = ls.AddVariable();
	Variable* x2 = ls.AddVariable();
	Variable* x3 = ls.AddVariable();

	Constraint* c1 = ls.AddConstraint(1, x1, 1, x2, kLE, 100);
	ls.AddConstraint(1, x1, kGE, 10);

	// Replaces the summands of a constraint that is in a specification,
	// deleting the old ones (what ALM's Area::SetLeft() and friends do).
	c1->SetLeftSide(1, x1, 2, x3);
	c1->SetLeftSide(2, x1, 1, x3);

	// x2 is no longer used, x1 and x3 are
	bool ok = true;
	if (ls.UsedVariables().CountItems() != 2) {
		printf("FAIL: %d used variables, expected 2\n",
			(int)ls.UsedVariables().CountItems());
		ok = false;
	}
	ResultType result = ls.Solve();
	printf("ls: %s\n", ls.ToString().String());
	PrintResults(ls.AllVariables());
	if (result != kOptimal) {
		printf("FAIL: result %d, expected kOptimal\n", (int)result);
		ok = false;
	}
	return ok;
}


bool
RemoveLastConstraint()
{
	LinearSpec ls;
	Variable* x1 = ls.AddVariable();

	Constraint* c1 = ls.AddConstraint(1.0, x1, OperatorType(kLE), 108);
	ls.RemoveConstraint(c1);

	// No used variables and no constraints are left. Solving must not
	// crash on the empty matrices; the result stays kInfeasible, as before.
	bool ok = true;
	if (ls.UsedVariables().CountItems() != 0) {
		printf("FAIL: %d used variables, expected 0\n",
			(int)ls.UsedVariables().CountItems());
		ok = false;
	}
	ls.Solve();
	return ok;
}


bool
RemoveConstraintFreesVariable()
{
	LinearSpec ls;
	Variable* x1 = ls.AddVariable();
	Variable* x2 = ls.AddVariable();

	ls.AddConstraint(1.0, x1, OperatorType(kLE), 108);
	Constraint* c2 = ls.AddConstraint(1.0, x2, OperatorType(kGE), 113);
	ls.RemoveConstraint(c2);

	// only x1 is still used: the remaining constraint can be solved
	bool ok = true;
	if (ls.UsedVariables().CountItems() != 1) {
		printf("FAIL: %d used variables, expected 1\n",
			(int)ls.UsedVariables().CountItems());
		ok = false;
	}
	ResultType result = ls.Solve();
	if (result != kOptimal) {
		printf("FAIL: result %d, expected kOptimal\n", (int)result);
		ok = false;
	}
	return ok;
}


bool
SameVariableTwice()
{
	// ALM builds left sides like this: the same variable in two summands.
	// The constraint merges them into one summand, 2 * x1 + 1 * x2.
	LinearSpec ls;
	Variable* x1 = ls.AddVariable();
	Variable* x2 = ls.AddVariable();

	Constraint* c = ls.AddConstraint(1.0, x1, 1.0, x2, 1.0, x1,
		OperatorType(kEQ), 10);
	ls.AddConstraint(1.0, x2, OperatorType(kEQ), 4);

	bool ok = true;
	SummandList* leftSide = c->LeftSide();
	if (leftSide->CountItems() != 2 || leftSide->ItemAt(0)->Var() != x1
		|| leftSide->ItemAt(0)->Coeff() != 2.0) {
		printf("FAIL: the summands of x1 were not merged into 2 * x1\n");
		ok = false;
	}
	ResultType result = ls.Solve();
	if (result != kOptimal) {
		printf("FAIL: result %d, expected kOptimal\n", (int)result);
		ok = false;
	} else if (fabs(x1->Value() - 3.0) > 1e-6) {
		printf("FAIL: x1 = %f, expected 3\n", x1->Value());
		ok = false;
	}
	return ok;
}


int
main()
{
	Test1();
	SoftConstraints();
	SoftInequalityConstraints();	
	bool ok = ReplaceLeftSide();
	ok = RemoveConstraintFreesVariable() && ok;
	ok = RemoveLastConstraint() && ok;
	ok = SameVariableTwice() && ok;
	printf("%s\n", ok ? "PASSED" : "FAILED");
	return ok ? 0 : 1;
}

